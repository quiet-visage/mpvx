#include "cloud/ytdlp.hpp"

#include "cloud/json.hpp"

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <charconv>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <thread>

extern char** environ;

namespace mpvx::cloud {

// --- Progress --------------------------------------------------------------------------------

namespace {

std::optional<double> parse_num(std::string_view s) noexcept {
    if (s.empty() || s == "NA" || s == "None") return std::nullopt;
    double v = 0;
    const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || p != s.data() + s.size() || !(v >= 0) || v > 1e18) return std::nullopt;
    return v;
}

} // namespace

std::optional<YtdlpProgress> parse_progress_line(std::string_view line) noexcept {
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.remove_suffix(1);
    std::string_view f[7];
    std::size_t n = 0;
    while (n < 7) {
        const auto tab = line.find('\t');
        f[n++] = line.substr(0, tab);
        if (tab == std::string_view::npos) {
            line = {};
            break;
        }
        line.remove_prefix(tab + 1);
    }
    if (n != 7 || !line.empty() || f[0] != "mpvx" || f[1].empty() || f[1].size() > 32) return std::nullopt;
    YtdlpProgress p;
    p.status = f[1];
    p.downloaded = static_cast<uint64_t>(parse_num(f[2]).value_or(0));
    const auto total = parse_num(f[3]);
    p.total = static_cast<uint64_t>(total ? *total : parse_num(f[4]).value_or(0));
    p.speed = parse_num(f[5]).value_or(0);
    p.eta = parse_num(f[6]).value_or(-1);
    return p;
}

// --- Planning --------------------------------------------------------------------------------

Result<wire::ytdlp::InfoDict> parse_info_json(std::string_view json) {
    auto r = json::read<wire::ytdlp::InfoDict>(json);
    if (!r) return fail(ErrorCode::Parse, "yt-dlp returned something mpvx could not read.");
    return std::move(*r);
}

Result<wire::ytdlp::Playlist> parse_playlist_json(std::string_view json) {
    return json::read<wire::ytdlp::Playlist>(json);
}

Result<TransferPlan> plan_transfer(const wire::ytdlp::InfoDict& info) {
    if (info.is_live.value_or(false) || info.live_status == "is_live" || info.live_status == "is_upcoming") {
        return fail(ErrorCode::Refused, "Live streams can't be saved.");
    }
    const bool drm = info.has_drm.value_or(false) ||
                     (info.requested_formats &&
                      std::ranges::any_of(*info.requested_formats, [](const auto& f) { return f.has_drm.value_or(false); }));
    if (drm) return fail(ErrorCode::Refused, "This video is DRM-protected.");

    TransferPlan p;
    p.title = info.title.value_or("video");
    p.ext = info.ext.value_or("mkv");
    p.webpage_url = info.webpage_url.value_or(info.original_url.value_or(""));
    p.thumbnail = info.thumbnail.value_or("");
    if (info.id && info.extractor_key) p.source_key = *info.extractor_key + ":" + *info.id;

    const bool single = !info.requested_formats || info.requested_formats->empty();
    const std::string proto = info.protocol.value_or("");
    const bool plain_http = proto == "https" || proto == "http";
    const bool fragmented = info.fragments && !info.fragments->empty();
    if (single && plain_http && !fragmented && info.url) {
        p.kind = TransferKind::Direct;
        p.media_url = *info.url;
        if (info.http_headers) p.http_headers = *info.http_headers;
        if (info.format_id) p.format_ids = {*info.format_id};
        if (info.filesize) p.size = static_cast<uint64_t>(*info.filesize);
        return p;
    }
    p.kind = TransferKind::Staged;
    double total = 0;
    if (info.requested_formats) {
        for (const auto& f : *info.requested_formats) {
            if (f.format_id) p.format_ids.push_back(*f.format_id);
            total += f.filesize.value_or(f.filesize_approx.value_or(0));
        }
    } else {
        if (info.format_id) p.format_ids = {*info.format_id};
        total = info.filesize.value_or(info.filesize_approx.value_or(0));
    }
    if (total > 0) p.size = static_cast<uint64_t>(total);
    return p;
}

// --- Command lines ---------------------------------------------------------------------------

std::string effective_format(std::string_view configured, bool have_ffmpeg) {
    if (!have_ffmpeg) return "b";  // only single-file formats can be saved without merging
    return configured.empty() ? std::string("bv*+ba/b") : std::string(configured);
}

std::vector<std::string> resolve_argv(const YtdlpConfig& c, std::string_view url, std::string_view format,
                                      bool flat_playlist) {
    std::vector<std::string> a{c.binary, "-J", "--no-warnings"};
    if (flat_playlist) {
        a.emplace_back("--flat-playlist");
    } else {
        a.emplace_back("--no-playlist");
        if (!format.empty()) {
            a.emplace_back("-f");
            a.emplace_back(format);
        }
    }
    if (!c.cookies_from_browser.empty()) {
        a.emplace_back("--cookies-from-browser");
        a.emplace_back(c.cookies_from_browser);
    }
    a.emplace_back("--");
    a.emplace_back(url);
    return a;
}

std::vector<std::string> download_argv(const YtdlpConfig& c, std::string_view url, const std::vector<std::string>& format_ids,
                                       bool mp4, const std::string& staging, bool subtitles,
                                       const std::vector<std::string>& sub_langs, bool have_ffmpeg) {
    std::string fmt;
    for (std::size_t i = 0; i < format_ids.size(); ++i) fmt += (i ? "+" : "") + format_ids[i];
    std::vector<std::string> a{c.binary, "--newline", "--progress", "--no-warnings", "--no-playlist", "-c"};
    if (!fmt.empty()) {
        a.emplace_back("-f");
        a.emplace_back(fmt);
    }
    // Cover art: embedded in the file (players and mpvx's cover probe read it) and kept as
    // media.jpg, which the upload sends to Drive as the file's thumbnail. JPEG because MP4 can't
    // hold a WebP cover and Drive takes JPEG thumbnails. Embedding and converting both need
    // ffmpeg (yt-dlp fails the whole download without it): then the cover is only written as-is,
    // and is sent to Drive only if it happens to be a JPEG.
    if (have_ffmpeg) {
        a.insert(a.end(), {"--embed-thumbnail", "--write-thumbnail", "--convert-thumbnails", "jpg"});
    } else {
        a.emplace_back("--write-thumbnail");
    }
    a.insert(a.end(), {"--merge-output-format", mp4 ? "mp4" : "mkv", "-P", staging, "-o", "media.%(ext)s",
                       "--progress-template", std::string(kProgressTemplate), "--print-to-file", "after_move:filepath",
                       staging + "/result.txt"});
    // Subtitles are only saved embedded, which needs ffmpeg (no separate .srt files on Drive).
    if (subtitles && have_ffmpeg) {
        std::string langs;
        for (std::size_t i = 0; i < sub_langs.size(); ++i) langs += (i ? "," : "") + sub_langs[i];
        // Embedded as subtitle tracks (no separate .srt on Drive). yt-dlp deletes the subtitle
        // files after embedding because --write-subs isn't given.
        a.insert(a.end(), {"--embed-subs", "--sub-langs", langs.empty() ? std::string("en.*,en") : langs,
                           "--convert-subs", "srt"});
    }
    if (!c.cookies_from_browser.empty()) a.insert(a.end(), {"--cookies-from-browser", c.cookies_from_browser});
    a.emplace_back("--");
    a.emplace_back(url);
    return a;
}

// --- Processes -------------------------------------------------------------------------------

std::string find_executable(std::string_view name) {
    std::string out;
    if (name.find('/') != std::string_view::npos) {
        if (::access(std::string(name).c_str(), X_OK) == 0) out.assign(name);
        return out;
    }
    const char* path = std::getenv("PATH");
    std::string_view p = path ? path : "/usr/local/bin:/usr/bin:/bin";
    while (!p.empty()) {
        const auto colon = p.find(':');
        const std::string_view dir = p.substr(0, colon);
        p = colon == std::string_view::npos ? std::string_view{} : p.substr(colon + 1);
        if (dir.empty()) continue;
        out.assign(dir);
        out += '/';
        out += name;
        struct stat st{};
        if (::stat(out.c_str(), &st) == 0 && S_ISREG(st.st_mode) && ::access(out.c_str(), X_OK) == 0) return out;
    }
    out.clear();
    return out;
}

Result<ProcessResult> run_process(const std::vector<std::string>& argv, bool capture_stdout,
                                  const std::function<void(std::string_view)>& on_line, const std::atomic<bool>* cancel,
                                  std::size_t max_stdout) {
    if (argv.empty()) return fail(ErrorCode::Process, "Nothing to run.");
    int out_pipe[2];
    int err_pipe[2];
    if (::pipe2(out_pipe, O_CLOEXEC) != 0) return fail(ErrorCode::Process, "Could not start yt-dlp.");
    if (::pipe2(err_pipe, O_CLOEXEC) != 0) {
        ::close(out_pipe[0]);
        ::close(out_pipe[1]);
        return fail(ErrorCode::Process, "Could not start yt-dlp.");
    }
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_adddup2(&fa, out_pipe[1], 1);
    posix_spawn_file_actions_adddup2(&fa, err_pipe[1], 2);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP | POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF);
    posix_spawnattr_setpgroup(&attr, 0);
    sigset_t none;
    sigemptyset(&none);
    posix_spawnattr_setsigmask(&attr, &none);
    sigset_t def;
    sigemptyset(&def);
    sigaddset(&def, SIGPIPE);
    sigaddset(&def, SIGTERM);
    sigaddset(&def, SIGINT);
    posix_spawnattr_setsigdefault(&attr, &def);

    std::vector<std::string> env;
    for (char** e = environ; e && *e; ++e) {
        if (std::string_view(*e).starts_with("PYTHON")) continue;  // §7.6
        env.emplace_back(*e);
    }
    std::vector<char*> envp;
    for (auto& e : env) envp.push_back(e.data());
    envp.push_back(nullptr);
    std::vector<std::string> args = argv;
    std::vector<char*> argp;
    for (auto& a : args) argp.push_back(a.data());
    argp.push_back(nullptr);

    pid_t pid = -1;
    const bool has_slash = args[0].find('/') != std::string::npos;
    const int rc = has_slash ? posix_spawn(&pid, args[0].c_str(), &fa, &attr, argp.data(), envp.data())
                             : posix_spawnp(&pid, args[0].c_str(), &fa, &attr, argp.data(), envp.data());
    posix_spawn_file_actions_destroy(&fa);
    posix_spawnattr_destroy(&attr);
    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    if (rc != 0) {
        ::close(out_pipe[0]);
        ::close(err_pipe[0]);
        return fail(ErrorCode::Process, std::format("Could not run {}: {}", args[0], std::strerror(rc)));
    }

    ProcessResult res;
    std::deque<std::string> tail;
    std::string line_buf[2];
    pollfd fds[2] = {{out_pipe[0], POLLIN, 0}, {err_pipe[0], POLLIN, 0}};
    bool open[2] = {true, true};
    bool killed = false;
    std::chrono::steady_clock::time_point term_at{};
    auto emit = [&](std::string_view line) {
        if (on_line) on_line(line);
        tail.emplace_back(line.substr(0, 1000));
        if (tail.size() > 40) tail.pop_front();
    };
    while (open[0] || open[1]) {
        if (cancel && cancel->load() && !killed) {
            ::kill(-pid, SIGTERM);  // the whole group: also stops yt-dlp's ffmpeg child
            killed = true;
            term_at = std::chrono::steady_clock::now();
        }
        if (killed && std::chrono::steady_clock::now() - term_at > std::chrono::seconds(5)) ::kill(-pid, SIGKILL);
        if (::poll(fds, 2, 200) < 0 && errno != EINTR) break;
        for (int i = 0; i < 2; ++i) {
            if (!open[i] || !(fds[i].revents & (POLLIN | POLLHUP | POLLERR))) continue;
            char buf[16384];
            const ssize_t n = ::read(fds[i].fd, buf, sizeof(buf));
            if (n <= 0) {
                open[i] = false;
                fds[i].fd = -1;
                continue;
            }
            const std::string_view chunk(buf, static_cast<std::size_t>(n));
            if (i == 0 && capture_stdout) {
                if (res.stdout_data.size() + chunk.size() <= max_stdout) res.stdout_data.append(chunk);
                continue;
            }
            line_buf[i].append(chunk);
            std::size_t nl;
            while ((nl = line_buf[i].find_first_of("\r\n")) != std::string::npos) {
                if (nl > 0) emit(std::string_view(line_buf[i]).substr(0, nl));
                line_buf[i].erase(0, nl + 1);
            }
            if (line_buf[i].size() > 65536) line_buf[i].clear();
        }
    }
    for (auto& lb : line_buf) {
        if (!lb.empty()) emit(lb);
    }
    ::close(out_pipe[0]);
    ::close(err_pipe[0]);
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
    res.tail.assign(tail.begin(), tail.end());
    if (cancel && cancel->load()) return fail(ErrorCode::Cancelled, "Cancelled.");
    res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + (WIFSIGNALED(status) ? WTERMSIG(status) : 0);
    return res;
}

std::string probe_ytdlp_version(const std::string& binary) {
    std::string v;
    if (find_executable(binary).empty()) return v;
    auto r = run_process({binary, "--version"}, true, {}, nullptr, 4096);
    if (!r || r->exit_code != 0) return v;
    v = std::move(r->stdout_data);
    while (!v.empty() && (v.back() == '\n' || v.back() == '\r' || v.back() == ' ')) v.pop_back();
    return v;
}

// --- Names -----------------------------------------------------------------------------------

std::string sanitize_drive_name(std::string_view title, std::string_view ext) {
    std::string clean;
    for (char ch : title) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f) continue;
        clean.push_back(ch);
    }
    while (!clean.empty() && clean.back() == ' ') clean.pop_back();
    if (clean.empty()) clean = "video";
    const std::size_t budget = 200 - std::min<std::size_t>(ext.size() + 1, 20);
    if (clean.size() > budget) {
        std::size_t cut = budget;
        while (cut > 0 && (static_cast<unsigned char>(clean[cut]) & 0xC0) == 0x80) --cut;  // code-point boundary
        clean.resize(cut);
    }
    if (!ext.empty()) {
        clean += '.';
        clean += ext;
    }
    return clean;
}

std::string mime_for_ext(std::string_view ext) {
    if (ext == "mkv") return "video/x-matroska";
    if (ext == "mp4" || ext == "m4v") return "video/mp4";
    if (ext == "webm") return "video/webm";
    if (ext == "mov") return "video/quicktime";
    if (ext == "srt") return "application/x-subrip";
    if (ext == "mp3") return "audio/mpeg";
    if (ext == "m4a") return "audio/mp4";
    return "application/octet-stream";
}

} // namespace mpvx::cloud
