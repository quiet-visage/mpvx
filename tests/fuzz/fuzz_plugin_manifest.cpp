// Fuzz target: mpvx-plugin.json (docs/plugin-system-spec.md §4.2, §28.1).
#include "fuzz_support.hpp"
#include "plugin/manifest.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string_view>

using namespace mpvx::plugin;

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const auto m = parse_manifest({reinterpret_cast<const char*>(data), size});
    if (!m) {
        FUZZ_ASSERT(!m.error().message.empty());
        return 0;
    }
    FUZZ_ASSERT(m->manifest == 1 && m->protocol >= 1);
    FUZZ_ASSERT(is_plugin_id(m->id) && !m->name.empty());
    FUZZ_ASSERT(compare_versions(m->version, m->version) == 0);
    FUZZ_ASSERT(!m->entry.empty() && !m->entry.starts_with('/') && !m->entry.contains(".."));
    for (const auto& hosts : {m->stream_hosts, m->auth_hosts}) {
        FUZZ_ASSERT(std::ranges::all_of(hosts, is_host_pattern));
    }
    mpvx::SchemeTable table = mpvx::SchemeTable::builtin();
    for (const mpvx::SchemeRule& rule : m->schemes) {
        FUZZ_ASSERT(rule.owner == m->id);
        FUZZ_ASSERT(!mpvx::is_reserved_scheme(rule.scheme));
        FUZZ_ASSERT(table.add(rule) || table.known_scheme(rule.scheme + "://"));  // or it belongs to another plugin
    }
    return 0;
}
