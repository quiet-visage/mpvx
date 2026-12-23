#pragma once

// From a name to a checked, unpacked plugin that waits for the user's approval
// (docs/plugin-system-spec.md §11.4, steps 1 to 3). Blocking; one thread at a time.

#include "plugin/index_client.hpp"
#include "plugin/installer.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

namespace mpvx::plugin {

struct Candidate {
    Manifest manifest;
    PluginOrigin origin{PluginOrigin::Index};
    std::string repo;
    std::int64_t repository{0};    // GitHub's number, for unlisted ones
    std::filesystem::path folder;  // in .staging
};

class Packages {
public:
    Packages(IndexClient client, PluginStore store, SandboxTools tools, const std::atomic<bool>* cancel)
        : client_(std::move(client)), store_(std::move(store)), tools_(std::move(tools)), cancel_(cancel) {}

    [[nodiscard]] IndexClient& client() noexcept { return client_; }
    [[nodiscard]] const PluginStore& store() const noexcept { return store_; }

    // The best version for this system from the signed list.
    [[nodiscard]] Installed<Candidate> listed(const IndexEntry& entry, std::string_view mpvx_version);
    // `known`: the repository's number at the first installation; 0 = not installed.
    [[nodiscard]] Installed<Candidate> unlisted(const std::string& repo, std::int64_t known);
    void discard(const Candidate& c) const { remove_tree(c.folder); }

private:
    [[nodiscard]] Installed<Candidate> fetch(const Asset& asset, const std::filesystem::path& folder);
    // Before a download: whether it could be unpacked at all. `folder` is empty.
    [[nodiscard]] Installed<void> can_unpack(const std::filesystem::path& folder);
    IndexClient client_;
    PluginStore store_;
    SandboxTools tools_;
    const std::atomic<bool>* cancel_;
    bool isolation_works_{false};  // found out once
};

} // namespace mpvx::plugin
