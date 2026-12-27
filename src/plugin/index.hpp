#pragma once

// The signed list of plugins (docs/plugin-system-spec.md §11.3) and GitHub's releases for plugins
// that aren't on it (§11.4). Pure; downloading is in index_client.hpp.

#include "mpvx/plugin.hpp"

#include <chrono>
#include <cstdint>
#include <expected>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mpvx::plugin {

enum class InstallError : uint8_t {
    BadSignature, BadIndex, OldSerial, WrongSize, WrongHash, NoDigest, NoMatchingAsset, TooLarge, TooManyFiles, TimedOut,
    BadArchive, ForbiddenEntry, BadManifest, Mismatch, RepositoryChanged, RateLimited, Offline, DiskFull, NoIsolation, NoRelease,
};
[[nodiscard]] std::string_view install_error_text(InstallError e) noexcept;  // for the user

struct Asset {
    std::string name, url, sha256;  // 64 lowercase hex digits
    std::uint64_t size{0};
    friend bool operator==(const Asset&, const Asset&) = default;
};
struct IndexVersion {
    std::string version, min_mpvx;
    int protocol{0};
    std::vector<Permission> permissions;
    std::map<std::string, Asset> assets;  // by "linux-x86_64", "linux-aarch64" or "any"
    friend bool operator==(const IndexVersion&, const IndexVersion&) = default;
};
struct IndexEntry {
    std::string id, name, description, repo;  // repo: "owner/name"
    bool official{false};
    std::vector<IndexVersion> versions;
    std::vector<std::string> revoked;
    friend bool operator==(const IndexEntry&, const IndexEntry&) = default;
};
struct Index {
    std::uint64_t serial{0};
    std::chrono::sys_seconds expires;
    std::vector<IndexEntry> plugins;

    [[nodiscard]] const IndexEntry* find(std::string_view id) const noexcept;
    // More than 30 days past `expires`: installing from it shows a warning.
    [[nodiscard]] bool outdated(std::chrono::sys_seconds now) const noexcept;
    [[nodiscard]] bool revoked(std::string_view id, std::string_view version) const noexcept;
};

// `signature`: 64 raw bytes over exactly these bytes. Any of the keys will do. Before anything reads
// the JSON.
[[nodiscard]] bool verify_index(std::string_view index, std::string_view signature, const std::vector<PublicKey>& keys);
// Leaves out what this mpvx doesn't understand: a version with an unknown permission, for example.
[[nodiscard]] std::expected<Index, InstallError> read_index(std::string_view index, std::uint64_t last_serial);

struct Offer {
    std::string version;
    std::vector<Permission> permissions;
    Asset asset;
    friend bool operator==(const Offer&, const Offer&) = default;
};
// The highest version that isn't revoked and runs here. `platform`: "linux-x86_64".
[[nodiscard]] std::optional<Offer> best_offer(const IndexEntry& entry, std::string_view mpvx_version, std::string_view platform);
[[nodiscard]] std::string_view this_platform() noexcept;

// --- Plugins that aren't in the index (§11.4) ---
struct Release {
    std::string version;  // the tag without a leading "v"
    std::vector<Asset> assets;  // sha256 is "" where GitHub has no digest
};
[[nodiscard]] std::expected<Release, InstallError> read_release(std::string_view json);  // GitHub's /releases/latest
struct Repository {
    RepositoryInfo info;     // without the picture
    std::string avatar_url;  // on GitHub's own server; "" = none
};
[[nodiscard]] std::expected<Repository, InstallError> read_repository(std::string_view json);  // GitHub's /repos/<owner>/<name>
// The one for this platform, else the one for any. None or several is an error.
[[nodiscard]] std::expected<Asset, InstallError> pick_unlisted_asset(const std::vector<Asset>& assets, std::string_view platform);
[[nodiscard]] std::optional<std::string> parse_digest(std::string_view digest);  // "sha256:<64 hex>" → lowercase hex
[[nodiscard]] bool is_repository(std::string_view s) noexcept;                   // "owner/name"
[[nodiscard]] bool same_repository(std::string_view a, std::string_view b) noexcept;  // to GitHub, "Owner/Name" is the same

} // namespace mpvx::plugin
