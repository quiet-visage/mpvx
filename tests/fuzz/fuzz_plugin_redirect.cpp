// Fuzz target: the request that arrives at 127.0.0.1 at the end of a sign-in
// (docs/plugin-system-spec.md §10.2).
#include "fuzz_support.hpp"
#include "plugin/sign_in.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <variant>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace mpvx::plugin;
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    const auto r = parse_redirect(in, 4000);
    if (const auto* p = std::get_if<QueryParams>(&r)) {
        FUZZ_ASSERT(in.starts_with("GET /?"));
        FUZZ_ASSERT(in.contains("127.0.0.1:4000"));  // only this listener's Host
        FUZZ_ASSERT(p->contains("state"));
        FUZZ_ASSERT(p->contains("code") || p->contains("error"));
    }
    return 0;
}
