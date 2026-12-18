#pragma once

// GUI-thread bridge between CloudService and the CloudUi global (docs/google-drive-spec.md §4.1,
// §6.7, §7.1, §7.12, §8.2). Every CloudService callback arrives on a service thread and is re-posted
// to the event loop here; model updates are coalesced (one per event-loop turn).

#include "app-window.h"
#include "mpvx/config.hpp"
#include "mpvx/file_dialog.hpp"

#include <chrono>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#if MPVX_HAS_CLOUD
#include "mpvx/cloud.hpp"
#endif

namespace mpvx::app {

struct CloudControllerDeps {
    // Picks a .json file (portal / zenity); calls back on the GUI thread.
    std::function<void(std::function<void(DialogResult)>)> pick_json_file;
    std::function<void(const std::string& url)> open_url;       // browser / xdg-open
    std::function<void(const std::string& uri)> play;           // play a gdrive:// file
    std::function<std::string()> current_media_url;            // "" unless http(s)
    std::function<std::string()> current_ytdl_json;
    std::function<std::string()> current_ytdl_format;
    std::function<void(std::string)> notify;                    // in-app toast
    std::function<void(const std::string& title, const std::string& body)> desktop_notify;
    std::function<bool()> window_unfocused;                     // minimized → desktop notification
    std::function<std::vector<std::pair<std::string, std::string>>()> roots_needing_sign_in;
    std::function<void()> library_changed;                      // rescan (Drive index changed)
    // XDG Videos: written into library.roots before the first Drive root is added to an empty
    // list, so the implicit local default doesn't disappear.
    std::function<std::filesystem::path()> default_library_root;
};

class CloudController : public std::enable_shared_from_this<CloudController> {
public:
#if MPVX_HAS_CLOUD
    static std::shared_ptr<CloudController> install(const slint::ComponentHandle<MainWindow>& ui,
                                                    std::shared_ptr<cloud::CloudService> cloud,
                                                    std::shared_ptr<ConfigStore> store, CloudControllerDeps deps);
#else
    static std::shared_ptr<CloudController> install(const slint::ComponentHandle<MainWindow>& ui,
                                                    std::shared_ptr<ConfigStore> store, CloudControllerDeps deps);
#endif

    // [cloud] changed (or startup).
    void apply_config(const Config& cfg);
    // RootList "Add Google Drive folder…": calls back with a gdrive:// root URI, or "" if cancelled.
    void pick_drive_folder(std::function<void(std::string)> done);
    [[nodiscard]] std::pair<std::string, std::string> describe_root(std::string_view uri) const;
    [[nodiscard]] std::string settings_summary() const;
    // Refresh the CloudUi models now (tests).
    void refresh_models();
    // Drive link pasted into the URL field: resolves and plays (or offers the folder as a root).
    // Returns false if `url` isn't a Drive link.
    bool open_drive_link(const std::string& url, std::function<void(std::string message)> on_error);

private:
    CloudController(slint::ComponentWeakHandle<MainWindow> ui, std::shared_ptr<ConfigStore> store, CloudControllerDeps deps);
    void wire(MainWindow& ui);
    void schedule_refresh();

    // Folder browser
    enum class BrowserMode { AddRoot, SaveTarget };
    void open_browser(BrowserMode mode,
                      std::function<void(std::string uri, std::string folder_id, std::string folder_name, std::string account)> done,
                      const std::string& preselect_account = {});
#if MPVX_HAS_CLOUD
    // Default Drive library folder (the account's "mpvx" folder), added once per account.
    void setup_default_library(const std::vector<cloud::Account>& accounts);
    // Sets `account`'s library folder: replaces its first gdrive:// root, or adds one.
    void set_library_folder(const std::string& account, const std::string& uri);
#endif
    void browser_load();
    void browser_push_models();
    void browser_finish(bool confirmed);

    // Save
    void save_submit();
    void save_queue(bool allow_duplicate);
    void save_current();
    void push_save_target();

    void post(std::function<void(CloudController&)> fn);

    slint::ComponentWeakHandle<MainWindow> ui_;
    std::shared_ptr<ConfigStore> store_;
    CloudControllerDeps deps_;
#if MPVX_HAS_CLOUD
    std::shared_ptr<cloud::CloudService> cloud_;
    bool refresh_pending_{false};
    std::set<std::string> library_setup_pending_;
    // Accounts whose "mpvx" folder couldn't be created: not tried again before this time.
    std::map<std::string, std::chrono::steady_clock::time_point> library_setup_retry_after_;
    std::chrono::steady_clock::time_point last_library_refresh_{};
    bool library_refresh_pending_{false};

    struct Browser {
        BrowserMode mode{BrowserMode::AddRoot};
        std::vector<std::string> accounts;  // account ids, in browser-accounts order
        int account{0};
        struct Place {
            std::string key, name;
        };
        std::vector<Place> places;
        int place{0};
        struct Crumb {
            std::string id, name;
            bool writable{false};
        };
        std::vector<Crumb> stack;  // below the place root
        std::vector<cloud::FolderEntry> folders;
        bool loading{false};
        std::string error;
        std::function<void(std::string, std::string, std::string, std::string)> done;
    } browser_;

    struct Save {
        cloud::SaveTarget target;
        std::string ytdl_json;
        std::string format;
        std::vector<std::string> playlist_titles;
        std::vector<bool> playlist_selected;
        std::string playlist_title;
        std::string duplicate_link;
    } save_;

    // Replies carry the serial of their request and are dropped when it is no longer current.
    // Kept outside Browser and Save: resetting those must never bring an old serial back.
    uint64_t browser_serial_{0};
    uint64_t places_serial_{0};
    uint64_t save_serial_{0};

    void sync_tick();
    slint::Timer sync_timer_;
    int sync_ticks_{0};
#endif
};

} // namespace mpvx::app
