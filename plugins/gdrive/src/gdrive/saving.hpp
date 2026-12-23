#pragma once

// Saving online videos to Drive: the dialogs before it, and the transfers, which mpvx shows as jobs
// (docs/google-drive-spec.md §7, docs/plugin-system-spec.md §10.4, §10.5).

#include "cloud/transfer_queue.hpp"
#include "gdrive/account_service.hpp"
#include "gdrive/options.hpp"
#include "gdrive/pool.hpp"
#include "gdrive/settings.hpp"
#include "sdk/client.hpp"

#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::gdrive {

// The programs that saving needs.
struct Tools {
    bool known{false};       // looked for
    std::string ytdlp;       // its version, "" = there is none
    bool ffmpeg{false};
    std::string js_runtime;  // the name, "" = there is none
    std::string js_argument; // for yt-dlp's --js-runtimes, "" = it finds the runtime itself
    friend bool operator==(const Tools&, const Tools&) = default;
};
// `path`: the user's choice, or "". `find` gives the path of a program, or "".
[[nodiscard]] Tools find_js_runtime(Tools t, std::string_view path, const std::function<std::string(std::string_view)>& find);

class Saving {
public:
    struct Deps {
        sdk::Client& mpvx;
        AccountService& accounts;
        const Options& options;
        std::filesystem::path state_dir, cache_dir;
        std::function<Settings()> settings;
        std::function<void()> changed;  // something on the plugin's page
        std::function<void(const std::string& account, const std::string& file)> uploaded;
    };
    explicit Saving(Deps deps);
    ~Saving();

    void start();  // the transfers that are left from the last time
    void stop();
    void find_tools();  // starts yt-dlp, which can take a second
    void poke() { transfers_.poke(); }  // an account can be used again, or a setting has changed

    [[nodiscard]] Tools tools() const;
    [[nodiscard]] bool other_window() const { return transfers_.read_only(); }
    [[nodiscard]] bool has_transfers(std::string_view account) const;

    // Commands. They show dialogs and wait for them.
    using Cancel = const std::atomic<bool>&;
    [[nodiscard]] plugin::Result<void> save_playing(Cancel cancel);
    [[nodiscard]] plugin::Result<void> save_address(Cancel cancel);
    // `verb`: pause, resume, retry, cancel or remove
    void change(std::string_view verb, const std::string& transfer);
    void cancel_all(const std::string& account);

private:
    struct Request {
        std::string url, title;
        std::string info;  // yt-dlp's answer, if it is known already
    };
    struct Target {
        cloud::SaveTarget to;
        std::string label;
    };
    [[nodiscard]] std::vector<Target> targets() const;
    [[nodiscard]] plugin::Result<cloud::SaveTarget> ask_target(Request& r, bool with_address);
    [[nodiscard]] plugin::Result<void> save(Request r, const cloud::SaveTarget& to, Cancel cancel);
    // nullopt: not a playlist. Otherwise the number of transfers.
    [[nodiscard]] plugin::Result<std::optional<std::size_t>> save_playlist(const Request& r, const cloud::SaveTarget& to, Cancel cancel);
    [[nodiscard]] plugin::Result<bool> save_again(const std::string& key, const cloud::SaveTarget& to);
    [[nodiscard]] cloud::YtdlpConfig ytdlp(const std::string& url) const;
    [[nodiscard]] cloud::Result<std::string> run_ytdlp(const std::string& url, const std::string& format, bool playlist, Cancel cancel) const;
    void jobs_changed();
    void show_jobs();

    const Deps d_;
    mutable std::mutex mu_;
    Tools tools_;
    std::map<std::string, std::string> shown_;  // jobs, as mpvx knows them
    std::optional<bool> autostart_;
    std::atomic<bool> showing_{false};
    cloud::TransferQueue transfers_;
    Pool pool_{1};  // last: its work uses the rest
};

} // namespace mpvx::gdrive
