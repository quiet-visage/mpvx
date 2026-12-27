// Fuzz target: the list of plugins, and GitHub's answers about releases (docs/plugin-system-spec.md
// §11.3, §11.4, §28.1).
#include "fuzz_support.hpp"
#include "plugin/index.hpp"
#include "plugin/manifest.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

using namespace mpvx::plugin;

namespace {

bool is_hash(std::string_view s) {
    return s.size() == 64 && std::ranges::all_of(s, [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    if (const auto index = read_index(text, 3)) {
        FUZZ_ASSERT(index->serial >= 3);
        for (const IndexEntry& e : index->plugins) {
            FUZZ_ASSERT(is_plugin_id(e.id) && is_repository(e.repo));
            FUZZ_ASSERT(index->find(e.id) == &e);  // no ID twice
            const auto offer = best_offer(e, "0.2.0", "linux-x86_64");
            if (!offer) continue;
            FUZZ_ASSERT(!index->revoked(e.id, offer->version));
            FUZZ_ASSERT(is_hash(offer->asset.sha256) && offer->asset.size > 0);
            FUZZ_ASSERT(offer->asset.url.starts_with("https://github.com/"));
        }
    }
    if (const auto release = read_release(text)) {
        const auto asset = pick_unlisted_asset(release->assets, "linux-x86_64");
        FUZZ_ASSERT(!asset || asset->sha256.empty() || is_hash(asset->sha256));
    }
    if (const auto repository = read_repository(text)) {
        FUZZ_ASSERT(is_repository(repository->info.owner + "/" + repository->info.name));
        FUZZ_ASSERT(repository->avatar_url.empty() || repository->avatar_url.starts_with("https://avatars.githubusercontent.com/"));
    }
    if (const auto digest = parse_digest(text)) FUZZ_ASSERT(is_hash(*digest));
    return 0;
}
