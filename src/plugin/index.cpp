#include "plugin/index.hpp"

#include "plugin/manifest.hpp"
#include "sdk/channel.hpp"
#include "sdk/json.hpp"

#include <openssl/evp.h>

#include <algorithm>
#include <charconv>
#include <format>
#include <memory>
#include <utility>

namespace mpvx::plugin {

// Member names are the JSON names.
namespace index_json {

struct AssetEntry {
    std::string url;
    std::uint64_t size{0};
    std::string sha256;
};
struct VersionEntry {
    std::string version;
    int protocol{0};
    std::string min_mpvx;
    std::vector<std::string> permissions;
    std::map<std::string, AssetEntry> assets;
};
struct PluginEntry {
    std::string id, name, description, repo;
    bool official{false};
    std::vector<VersionEntry> versions;
    std::vector<std::string> revoked;
};
struct File {
    int index{0};
    std::uint64_t serial{0};
    std::string expires;
    std::vector<PluginEntry> plugins;
};

struct ReleaseAsset {
    std::string name, browser_download_url;
    std::uint64_t size{0};
    std::optional<std::string> digest;
};
struct GithubRelease {
    std::string tag_name;
    std::vector<ReleaseAsset> assets;
};
struct GithubOwner {
    std::string login;
    std::optional<std::string> avatar_url;
};
struct GithubRepository {
    std::string name;
    GithubOwner owner;
    std::optional<std::string> description, language, pushed_at;
    std::uint64_t stargazers_count{0}, forks_count{0}, open_issues_count{0};
};

} // namespace index_json

namespace {

constexpr std::chrono::days kGrace{30};
constexpr int kProtocol = 1;
constexpr std::string_view kDownloads = "https://github.com/";
constexpr std::string_view kAvatars = "https://avatars.githubusercontent.com/";

[[nodiscard]] bool is_sha256(std::string_view s) noexcept {
    return s.size() == 64 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

// "2027-03-22T00:00:00Z"
[[nodiscard]] std::optional<std::chrono::sys_seconds> parse_time(std::string_view s) {
    constexpr std::string_view shape = "0000-00-00T00:00:00Z";
    if (s.size() != shape.size()) return std::nullopt;
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (shape[i] == '0' ? s[i] < '0' || s[i] > '9' : s[i] != shape[i]) return std::nullopt;
    }
    const auto number = [&](std::size_t at, std::size_t n) {
        int v = 0;
        std::from_chars(s.data() + at, s.data() + at + n, v);
        return v;
    };
    const std::chrono::year_month_day day{std::chrono::year(number(0, 4)), std::chrono::month(static_cast<unsigned>(number(5, 2))),
                                          std::chrono::day(static_cast<unsigned>(number(8, 2)))};
    if (!day.ok() || number(11, 2) > 23 || number(14, 2) > 59 || number(17, 2) > 59) return std::nullopt;
    return std::chrono::sys_days(day) + std::chrono::hours(number(11, 2)) + std::chrono::minutes(number(14, 2)) + std::chrono::seconds(number(17, 2));
}

[[nodiscard]] std::optional<IndexVersion> version_from(index_json::VersionEntry&& v) {
    if (!compare_versions(v.version, v.version) || !compare_versions(v.min_mpvx, v.min_mpvx)) return std::nullopt;
    IndexVersion out;
    for (const std::string& name : v.permissions) {
        const auto p = permission_from(name);
        if (!p) return std::nullopt;
        out.permissions.push_back(*p);
    }
    for (auto& [platform, a] : v.assets) {
        if (a.size == 0 || !is_sha256(a.sha256) || !a.url.starts_with(kDownloads)) return std::nullopt;
        std::string file = a.url.substr(a.url.rfind('/') + 1);
        out.assets.emplace(platform, Asset{std::move(file), std::move(a.url), std::move(a.sha256), a.size});
    }
    out.version = std::move(v.version);
    out.min_mpvx = std::move(v.min_mpvx);
    out.protocol = v.protocol;
    return out;
}

} // namespace

std::string_view install_error_text(InstallError e) noexcept {
    switch (e) {
        case InstallError::BadSignature: return "The list of plugins isn't signed by mpvx's developers.";
        case InstallError::BadIndex: return "The list of plugins can't be read. You may need a newer mpvx.";
        case InstallError::OldSerial: return "The list of plugins is older than the one mpvx already has.";
        case InstallError::WrongSize:
        case InstallError::WrongHash: return "The download isn't the file it should be.";
        case InstallError::NoDigest: return "This release has no checksum, so mpvx can't tell whether the download is right.";
        case InstallError::NoMatchingAsset: return "This release has no package for this system.";
        case InstallError::TooLarge: return "The package is larger than 200 MiB when unpacked.";
        case InstallError::TooManyFiles: return "The package has more than 5000 files.";
        case InstallError::TimedOut: return "Unpacking took too long.";
        case InstallError::BadArchive: return "The package can't be unpacked.";
        case InstallError::ForbiddenEntry: return "The package contains links, special files or folders that can't be read, which aren't allowed.";
        case InstallError::BadManifest: return "The package has no valid mpvx-plugin.json.";
        case InstallError::Mismatch: return "The package isn't what the list of plugins says it is.";
        case InstallError::RepositoryChanged: return "The repository now belongs to someone else, or was created again. mpvx doesn't update from it.";
        case InstallError::RateLimited: return "GitHub allows only a limited number of requests per hour. Try again later.";
        case InstallError::Offline: return "The server can't be reached.";
        case InstallError::DiskFull: return "There isn't enough free space.";
        case InstallError::NoIsolation: return "mpvx can't isolate programs on this system, so it doesn't unpack or install plugins.";
        case InstallError::NoRelease: return "There is no such repository on GitHub, or it has no release that mpvx can use.";
    }
    return "";
}

const IndexEntry* Index::find(std::string_view id) const noexcept {
    const auto it = std::ranges::find(plugins, id, &IndexEntry::id);
    return it == plugins.end() ? nullptr : &*it;
}

bool Index::outdated(std::chrono::sys_seconds now) const noexcept { return now > expires + kGrace; }

bool Index::revoked(std::string_view id, std::string_view version) const noexcept {
    const IndexEntry* const e = find(id);
    return e != nullptr && std::ranges::contains(e->revoked, version);
}

bool verify_index(std::string_view index, std::string_view signature, const std::vector<PublicKey>& keys) {
    if (signature.size() != 64) return false;
    const auto bytes = [](std::string_view s) { return reinterpret_cast<const unsigned char*>(s.data()); };
    return std::ranges::any_of(keys, [&](const PublicKey& key) {
        const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> pkey(
            EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, nullptr, key.data(), key.size()), EVP_PKEY_free);
        const std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        return pkey && ctx && EVP_DigestVerifyInit(ctx.get(), nullptr, nullptr, nullptr, pkey.get()) == 1 &&
               EVP_DigestVerify(ctx.get(), bytes(signature), signature.size(), bytes(index), index.size()) == 1;
    });
}

std::expected<Index, InstallError> read_index(std::string_view text, std::uint64_t last_serial) {
    index_json::File file;
    if (sdk::json::read_into<sdk::json::kStrictRead>(file, text) || file.index != 1) return std::unexpected(InstallError::BadIndex);
    const auto expires = parse_time(file.expires);
    if (!expires) return std::unexpected(InstallError::BadIndex);
    if (file.serial < last_serial) return std::unexpected(InstallError::OldSerial);
    Index out{.serial = file.serial, .expires = *expires, .plugins = {}};
    for (index_json::PluginEntry& p : file.plugins) {
        if (!is_plugin_id(p.id) || !is_repository(p.repo) || out.find(p.id)) continue;
        IndexEntry e;
        e.id = std::move(p.id);
        e.name = truncate_chars(to_valid_utf8(p.name), 40);
        e.description = truncate_chars(to_valid_utf8(p.description), 200);
        e.repo = std::move(p.repo);
        e.official = p.official;
        e.revoked = std::move(p.revoked);
        for (index_json::VersionEntry& v : p.versions) {
            if (auto version = version_from(std::move(v))) e.versions.push_back(std::move(*version));
        }
        out.plugins.push_back(std::move(e));
    }
    return out;
}

std::optional<Offer> best_offer(const IndexEntry& entry, std::string_view mpvx_version, std::string_view platform) {
    std::optional<Offer> best;
    for (const IndexVersion& v : entry.versions) {
        if (v.protocol != kProtocol || std::ranges::contains(entry.revoked, v.version)) continue;
        if (compare_versions(v.min_mpvx, mpvx_version).value_or(1) > 0) continue;
        if (best && compare_versions(v.version, best->version).value_or(-1) <= 0) continue;
        auto asset = v.assets.find(std::string(platform));
        if (asset == v.assets.end()) asset = v.assets.find("any");
        if (asset != v.assets.end()) best = Offer{v.version, v.permissions, asset->second};
    }
    return best;
}

std::string_view this_platform() noexcept {
#if defined(__x86_64__)
    return "linux-x86_64";
#elif defined(__aarch64__)
    return "linux-aarch64";
#else
    return "linux-unknown";
#endif
}

std::expected<Repository, InstallError> read_repository(std::string_view json) {
    index_json::GithubRepository r;
    if (sdk::json::read_into(r, json) || !is_repository(r.owner.login + "/" + r.name)) return std::unexpected(InstallError::BadIndex);
    Repository out;
    out.info.name = std::move(r.name);
    out.info.owner = std::move(r.owner.login);
    out.info.description = truncate_chars(to_valid_utf8(r.description.value_or("")), 200);
    out.info.language = truncate_chars(to_valid_utf8(r.language.value_or("")), 40);
    out.info.stars = r.stargazers_count;
    out.info.forks = r.forks_count;
    out.info.issues = r.open_issues_count;
    out.info.updated = parse_time(r.pushed_at.value_or(""));
    if (r.owner.avatar_url && r.owner.avatar_url->starts_with(kAvatars)) out.avatar_url = std::move(*r.owner.avatar_url);
    return out;
}

std::expected<Release, InstallError> read_release(std::string_view json) {
    index_json::GithubRelease r;
    if (sdk::json::read_into(r, json)) return std::unexpected(InstallError::BadIndex);
    std::string_view version = r.tag_name;
    if (version.starts_with('v')) version.remove_prefix(1);
    if (!compare_versions(version, version)) return std::unexpected(InstallError::BadIndex);
    Release out;
    out.version = version;
    for (index_json::ReleaseAsset& a : r.assets) {
        auto digest = parse_digest(a.digest.value_or(""));
        if (!a.browser_download_url.starts_with(kDownloads)) continue;
        out.assets.push_back({std::move(a.name), std::move(a.browser_download_url), std::move(digest).value_or(""), a.size});
    }
    return out;
}

std::expected<Asset, InstallError> pick_unlisted_asset(const std::vector<Asset>& assets, std::string_view platform) {
    for (const std::string& ending : {std::format("-{}.tar.gz", platform), std::string("-any.tar.gz")}) {
        const auto matches = [&](const Asset& a) { return a.name.ends_with(ending); };
        const auto found = std::ranges::count_if(assets, matches);
        if (found == 0) continue;
        if (found > 1) break;
        const Asset& asset = *std::ranges::find_if(assets, matches);
        if (asset.sha256.empty()) return std::unexpected(InstallError::NoDigest);
        return asset;
    }
    return std::unexpected(InstallError::NoMatchingAsset);
}

std::optional<std::string> parse_digest(std::string_view digest) {
    constexpr std::string_view prefix = "sha256:";
    if (!digest.starts_with(prefix)) return std::nullopt;
    std::string hex(digest.substr(prefix.size()));
    std::ranges::transform(hex, hex.begin(), [](char c) { return c >= 'A' && c <= 'F' ? static_cast<char>(c - 'A' + 'a') : c; });
    if (!is_sha256(hex)) return std::nullopt;
    return hex;
}

// GitHub's rules for names of accounts and repositories.
bool is_repository(std::string_view s) noexcept {
    const auto slash = s.find('/');
    if (slash == std::string_view::npos) return false;
    const std::string_view owner = s.substr(0, slash);
    const std::string_view name = s.substr(slash + 1);
    const auto letter = [](char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'); };
    const auto all = [&](std::string_view part, std::string_view extra) {
        return std::ranges::all_of(part, [&](char c) { return letter(c) || extra.contains(c); });
    };
    return !owner.empty() && owner.size() <= 39 && !owner.starts_with('-') && all(owner, "-") && !name.empty() && name.size() <= 100 &&
           name != "." && name != ".." && all(name, "-_.");
}

bool same_repository(std::string_view a, std::string_view b) noexcept {
    const auto lower = [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; };
    return std::ranges::equal(a, b, {}, lower, lower);
}

} // namespace mpvx::plugin
