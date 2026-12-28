// Fuzz target: gdrive:// addresses (docs/google-drive-spec.md §3.3, §12.4).
#include "fuzz_support.hpp"
#include "gdrive/uri.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    if (auto u = mpvx::gdrive::parse_address(in)) {
        FUZZ_ASSERT(mpvx::cloud::is_drive_id(u->account));
        FUZZ_ASSERT(u->id.empty() || mpvx::cloud::is_drive_id(u->id));
        const std::string f = mpvx::gdrive::format_address(*u);
        FUZZ_ASSERT(f == in);  // one spelling per URI
        auto back = mpvx::gdrive::parse_address(f);
        FUZZ_ASSERT(back && *back == *u);
    }
    return 0;
}
