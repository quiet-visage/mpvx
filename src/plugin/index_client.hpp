#pragma once

// Downloads the list of plugins, releases on GitHub, and packages (docs/plugin-system-spec.md §11.3,
// §11.4). Blocking: for the worker that installs plugins, and only for that thread.

#include "plugin/index.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

struct InstallFailure {
    InstallError error{InstallError::Offline};
    std::string text;  // for the user
};
[[nodiscard]] std::unexpected<InstallFailure> install_failure(InstallError e);
template <typename T>
using Installed = std::expected<T, InstallFailure>;

[[nodiscard]] Fetch https_fetch(const std::atomic<bool>* cancel);

// The keys that sign the list: the current one and its successor. Empty until they exist.
[[nodiscard]] const std::vector<PublicKey>& index_keys();

class IndexClient {
public:
    // `copy`: where the last good list is kept, with its signature beside it.
    IndexClient(Fetch fetch, std::vector<PublicKey> keys, std::filesystem::path copy);

    [[nodiscard]] std::optional<Index> saved() const;  // checked again
    // Downloads the list and keeps it. An error leaves the copy as it is.
    [[nodiscard]] Installed<Index> refresh(std::uint64_t last_serial);

    struct Unlisted {
        std::int64_t repository{0};  // GitHub's number for it, which a new owner of the name doesn't get
        std::string version;
        Asset asset;
    };
    [[nodiscard]] Installed<Unlisted> latest_release(const std::string& repo, std::string_view platform);

    // From the copy in `folder` if it is less than a day old, or if GitHub can't be asked now.
    [[nodiscard]] Installed<RepositoryInfo> repository(const std::string& repo, const std::filesystem::path& folder);

    // Into `file`, which is only complete if this succeeds.
    [[nodiscard]] Installed<void> package(const Asset& asset, const std::filesystem::path& file) const;

private:
    [[nodiscard]] Installed<std::string> get(const std::string& url, std::size_t limit) const;
    [[nodiscard]] Installed<std::string> api(const std::string& path);
    Fetch fetch_;
    std::vector<PublicKey> keys_;
    std::filesystem::path copy_;
    std::chrono::system_clock::time_point api_blocked_until_;
    std::int64_t api_left_{60};  // requests that GitHub still allows until api_reset_
    std::chrono::system_clock::time_point api_reset_;
};

} // namespace mpvx::plugin
