// Fuzz target: watch-history.tsv parser/serializer & local path canonicalizer
// (docs/watch-history-resume-spec.md §9.2).

#include "fs_util.hpp"
#include "fuzz_support.hpp"
#include "mpvx/watch_history.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);

    // 1. Strict parser invariants
    const auto map = mpvx::parse_watch_history(text);
    for (const auto& [key, entry] : map) {
        FUZZ_ASSERT(!key.empty());
        FUZZ_ASSERT(std::isfinite(entry.position_sec) && entry.position_sec >= 0.0);
        FUZZ_ASSERT(std::isfinite(entry.duration_sec) && entry.duration_sec >= 0.0);
    }

    // 2. Round-trip idempotence
    const std::string once = mpvx::serialize_watch_history(map);
    const auto back = mpvx::parse_watch_history(once);
    FUZZ_ASSERT(back == map);
    FUZZ_ASSERT(mpvx::serialize_watch_history(back) == once);

    // 3. TSV field escape/unescape round-trip
    const std::string_view slice = text.substr(0, std::min<std::size_t>(text.size(), 512));
    FUZZ_ASSERT(mpvx::unescape_tsv_field(mpvx::escape_tsv_field(slice)) == slice);

    // 4. canonicalize_local_path never throws on arbitrary bytes (including NULs / .. traversal)
    const std::string canon = mpvx::canonicalize_local_path(slice);
    if (slice.find('\0') != std::string_view::npos) {
        FUZZ_ASSERT(canon.empty());
    }
    return 0;
}
