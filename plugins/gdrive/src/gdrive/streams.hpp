#pragma once

// Playing: where a video is, and what to do when Google refuses it (docs/plugin-system-spec.md §8).
// Also the folders that mpvx's dialog shows. Every function answers one request, and may wait.

#include "cloud/recent_cache.hpp"
#include "gdrive/account_service.hpp"
#include "gdrive/library.hpp"
#include "sdk/wire/source.hpp"

#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <set>
#include <string>

namespace mpvx::gdrive {

class Streams {
public:
    Streams(AccountService& accounts, Library& library) : accounts_(accounts), library_(library) {}

    using Cancel = const std::atomic<bool>&;
    [[nodiscard]] plugin::Result<plugin::wire::OpenSourceResult> open(const std::string& uri, Cancel cancel);
    [[nodiscard]] plugin::Result<plugin::wire::RenewResult> renew(const plugin::wire::RenewParams& p);
    [[nodiscard]] plugin::Result<plugin::wire::ThumbnailResult> thumbnail(const plugin::wire::ThumbnailParams& p, Cancel cancel);
    [[nodiscard]] plugin::Result<plugin::wire::SidecarsResult> sidecars(const std::string& uri, Cancel cancel);
    [[nodiscard]] plugin::Result<plugin::wire::ResolveLinkResult> resolve(const std::string& url);
    [[nodiscard]] plugin::Result<plugin::wire::BrowseResult> browse(const plugin::wire::BrowseParams& p);
    [[nodiscard]] plugin::Result<plugin::wire::BrowseEntry> create_folder(const plugin::wire::CreateFolderParams& p);

    // The user wants to play a file that Google calls harmful.
    void allow(const std::string& file);
    // From the lists, so that each picture doesn't need a question of its own.
    void saw_thumbnail(const std::string& file, const std::string& link);

private:
    [[nodiscard]] cloud::Result<plugin::wire::HttpSource> media(cloud::DriveApi& api, const std::string& file);
    [[nodiscard]] plugin::Result<plugin::wire::BrowseResult> places(const std::string& purpose);

    AccountService& accounts_;
    Library& library_;
    std::mutex mu_;
    std::set<std::string> allowed_;
    std::set<std::string> renewed_;  // addresses that got another key because of a 401 and haven't loaded anything since
    cloud::RecentCache<std::string> thumbnails_{2000, std::chrono::hours(1)};  // Google's links end after some hours
};

// Folders of source.browse that aren't folders of Google's.
inline constexpr std::string_view kMpvxFolder = "mpvx-folder";  // may not exist yet

} // namespace mpvx::gdrive
