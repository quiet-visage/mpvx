// Fuzz target: gdrive:// URI parsing and formatting (docs/google-drive-spec.md §3.3, §12.4).
#include "fuzz_support.hpp"
#include "mpvx/cloud_uri.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    if (auto u = mpvx::parse_cloud_uri(in)) {
        FUZZ_ASSERT(mpvx::is_drive_id(u->account));
        FUZZ_ASSERT(u->id.empty() || mpvx::is_drive_id(u->id));
        const std::string f = mpvx::format_cloud_uri(*u);
        FUZZ_ASSERT(f == in);  // one spelling per URI
        auto back = mpvx::parse_cloud_uri(f);
        FUZZ_ASSERT(back && *back == *u);
    }
    return 0;
}
