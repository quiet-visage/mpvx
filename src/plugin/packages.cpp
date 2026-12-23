#include "plugin/packages.hpp"

#include "plugin/isolation.hpp"

#include <algorithm>
#include <format>
#include <system_error>
#include <utility>
#include <vector>

namespace mpvx::plugin {

namespace fs = std::filesystem;

namespace {

[[nodiscard]] std::vector<Permission> sorted(std::vector<Permission> p) {
    std::ranges::sort(p);
    return p;
}

} // namespace

Installed<void> Packages::can_unpack(const fs::path& folder) {
    Installed<void> result;
    if (isolation_works_) return result;
    SandboxSpec spec;
    spec.id = "mpvx-install";
    spec.instance = folder.filename().string();
    spec.plugin_dir = spec.state_dir = spec.cache_data_dir = spec.run_dir = folder;
    const auto problem = check_isolation(tools_.launcher, tools_.bwrap, std::move(spec), cancel_);
    isolation_works_ = !problem;
    if (problem) {
        result = std::unexpected(InstallFailure{InstallError::NoIsolation,
                                                std::format("{} {}", install_error_text(InstallError::NoIsolation), problem->reason)});
    }
    return result;
}

Installed<Candidate> Packages::fetch(const Asset& asset, const fs::path& folder) {
    const fs::path archive = folder.string() + ".tar.gz";
    Installed<Candidate> result;
    if (const auto ready = can_unpack(folder); !ready) {
        result = std::unexpected(ready.error());
    } else if (const auto r = client_.package(asset, archive); !r) {
        result = std::unexpected(r.error());
    } else if (const auto u = unpack(archive, folder, tools_, {}, cancel_); !u) {
        result = install_failure(u.error());
    } else if (auto m = check_unpacked(folder); !m) {
        result = install_failure(m.error());
    } else {
        result->manifest = std::move(*m);
        result->folder = folder;
    }
    std::error_code ec;
    fs::remove(archive, ec);
    return result;
}

Installed<Candidate> Packages::listed(const IndexEntry& entry, std::string_view mpvx_version) {
    Installed<Candidate> c;
    const auto offer = best_offer(entry, mpvx_version, this_platform());
    if (!offer) {
        c = install_failure(InstallError::NoMatchingAsset);
        return c;
    }
    const auto folder = store_.make_staging();
    if (!folder) {
        c = install_failure(folder.error());
        return c;
    }
    c = fetch(offer->asset, *folder);
    if (c && (c->manifest.id != entry.id || c->manifest.version != offer->version || sorted(c->manifest.permissions) != sorted(offer->permissions))) {
        c = install_failure(InstallError::Mismatch);
    }
    if (c) {
        c->origin = PluginOrigin::Index;
        c->repo = entry.repo;
    } else {
        remove_tree(*folder);
    }
    return c;
}

Installed<Candidate> Packages::unlisted(const std::string& repo, std::int64_t known) {
    Installed<Candidate> c;
    const auto release = client_.latest_release(repo, this_platform());
    if (!release) {
        c = std::unexpected(release.error());
        return c;
    }
    if (known != 0 && release->repository != known) {
        c = install_failure(InstallError::RepositoryChanged);
        return c;
    }
    const auto folder = store_.make_staging();
    if (!folder) {
        c = install_failure(folder.error());
        return c;
    }
    c = fetch(release->asset, *folder);
    // The version offered as an update is the tag's.
    if (c && c->manifest.version != release->version) {
        c = std::unexpected(InstallFailure{InstallError::Mismatch, std::format("The release is tagged {}, but its mpvx-plugin.json says {}.", release->version,
                                                                               c->manifest.version)});
    }
    if (c) {
        c->origin = PluginOrigin::Unlisted;
        c->repo = repo;
        c->repository = release->repository;
    } else {
        remove_tree(*folder);
    }
    return c;
}

} // namespace mpvx::plugin
