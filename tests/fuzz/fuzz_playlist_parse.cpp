// Fuzz target: playlist files (docs/playlists-queue-spec.md §5.2, §8). Anything that parses
// stays within the guardrail limits, and parse -> serialize -> parse is a fixed point, so a
// file the store rewrites never changes meaning or loses unknown lines.

#include "fuzz_support.hpp"
#include "mpvx/playlists.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view text(reinterpret_cast<const char*>(data), size);
    auto p = mpvx::parse_playlist(text);
    if (!p) return 0;

    FUZZ_ASSERT(p->entries.size() <= mpvx::kMaxPlaylistEntries);
    FUZZ_ASSERT(mpvx::normalize_playlist_name(p->name) == p->name);
    for (const auto& e : p->entries) {
        FUZZ_ASSERT(!e.key.empty() && !e.path.empty());
        FUZZ_ASSERT(e.key.size() <= mpvx::kMaxPlaylistFieldBytes);
        FUZZ_ASSERT(mpvx::playlist_text_ok(e.path) && mpvx::playlist_text_ok(e.title));
        FUZZ_ASSERT(e.duration_sec >= 0.0);
    }

    const std::string once = mpvx::serialize_playlist(*p);
    auto back = mpvx::parse_playlist(once);
    FUZZ_ASSERT(back.has_value());
    FUZZ_ASSERT(*back == *p);
    FUZZ_ASSERT(mpvx::serialize_playlist(*back) == once);
    return 0;
}
