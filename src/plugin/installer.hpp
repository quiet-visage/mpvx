#pragma once

// Unpacks a downloaded plugin and puts it in its place (docs/plugin-system-spec.md §11.4, §11.5).
// Everything here blocks: for T10.

#include "plugin/index.hpp"
#include "plugin/manifest.hpp"
#include "plugin/sandbox.hpp"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mpvx::plugin {

struct InstallLimits {
    std::uintmax_t bytes{200u << 20};  // unpacked
    std::size_t files{5000};           // and folders
    std::chrono::milliseconds time{60'000};
};

struct SandboxTools {
    std::filesystem::path launcher, bwrap;  // bwrap: "" = isolation doesn't work here (§7.4), so nothing is unpacked
};

// The arguments of bwrap for tar: no network, the archive at /archive, `staging` at /staging.
[[nodiscard]] std::vector<std::string> unpack_argv(const std::filesystem::path& archive, const std::filesystem::path& staging,
                                                   const SystemLayout& sys);

// Unpacks with the system's tar, in a sandbox that sees the archive and can only write to `staging`,
// an empty folder. It holds whatever was unpacked, also after an error.
[[nodiscard]] std::expected<void, InstallError> unpack(const std::filesystem::path& archive, const std::filesystem::path& staging,
                                                       const SandboxTools& tools, const InstallLimits& limits = {},
                                                       const std::atomic<bool>* cancel = nullptr);

// No links, special files or names that aren't UTF-8, and a valid manifest at the top. Also gives
// every file ordinary permissions.
[[nodiscard]] std::expected<Manifest, InstallError> check_unpacked(const std::filesystem::path& staging, const InstallLimits& limits = {});

// $XDG_DATA_HOME/mpvx/plugins: <id>/<version>/, and .staging/ for what isn't installed yet.
class PluginStore {
public:
    explicit PluginStore(std::filesystem::path root) : root_(std::move(root)) {}

    [[nodiscard]] std::filesystem::path folder(std::string_view id, std::string_view version) const { return root_ / id / version; }
    // A new, empty folder. Deletes those that were left over a day ago or earlier.
    [[nodiscard]] std::expected<std::filesystem::path, InstallError> make_staging() const;
    // Moves the staging folder to its place. If that version is there already, it stays (E-73).
    [[nodiscard]] std::expected<std::filesystem::path, InstallError> put(const std::filesystem::path& staging, const Manifest& manifest) const;
    // Deletes the versions other than these two. "" = none. One that is InUse stays until the next time.
    void prune(std::string_view id, std::string_view keep, std::string_view also) const;
    void remove_version(std::string_view id, std::string_view version) const;  // unless it is InUse
    // All of them: what is left would be back at the next start.
    void remove(std::string_view id) const;

private:
    std::filesystem::path root_;
};

// Held while a version runs, so that it stays where it is: another mpvx window can update the plugin
// meanwhile (§18).
class InUse {
public:
    explicit InUse(const std::filesystem::path& folder);
    ~InUse();
    InUse(const InUse&) = delete;
    InUse& operator=(const InUse&) = delete;

private:
    int fd_;
};

// Also deletes folders that can't be written to.
void remove_tree(const std::filesystem::path& folder);

} // namespace mpvx::plugin
