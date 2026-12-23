// Fuzz target: a plugin's address templates and the addresses they accept (docs/plugin-system-spec.md
// §3.4, §28.1). Input: scheme, file, folder, root and history key, one per line; then addresses.
#include "fuzz_support.hpp"
#include "mpvx/remote_uri.hpp"

#include <cstddef>
#include <cstdint>
#include <ranges>
#include <string>
#include <string_view>
#include <vector>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    std::vector<std::string> lines;
    for (const auto part : in | std::views::split('\n')) lines.emplace_back(part.begin(), part.end());
    if (lines.size() < 5) return 0;

    mpvx::SchemeTable table = mpvx::SchemeTable::builtin();
    const auto before = table.rules().size();
    const bool added = table.add({lines[0], lines[1], lines[2], {lines[3]}, lines[4], "fuzz"}).has_value();
    FUZZ_ASSERT(table.rules().size() == before + (added ? 1 : 0));
    if (added) FUZZ_ASSERT(!mpvx::is_reserved_scheme(lines[0]) && lines[0] != "gdrive");

    for (const std::string& uri : lines | std::views::drop(5)) {
        const auto parsed = table.parse(uri);
        const auto key = table.history_key(uri);
        FUZZ_ASSERT(!key || (parsed && parsed->kind == mpvx::RemoteUriKind::File));
        if (key) FUZZ_ASSERT(key->starts_with(parsed->scheme + ":"));
        if (!parsed) continue;
        FUZZ_ASSERT(uri.starts_with(parsed->scheme + "://") && table.known_scheme(uri));
        FUZZ_ASSERT(parsed->space.empty() || mpvx::is_remote_id(parsed->space));
        FUZZ_ASSERT(parsed->id.empty() || mpvx::is_remote_id(parsed->id));
        FUZZ_ASSERT(parsed->kind != mpvx::RemoteUriKind::File || !parsed->id.empty());
        FUZZ_ASSERT(table.is_library_root(uri) == (parsed->kind != mpvx::RemoteUriKind::File));
        FUZZ_ASSERT(!mpvx::is_unclaimed_remote_uri(uri) || !mpvx::scheme_table().known_scheme(uri));
    }
    return 0;
}
