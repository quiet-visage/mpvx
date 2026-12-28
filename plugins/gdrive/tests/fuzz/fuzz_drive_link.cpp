// Fuzz target: Drive share-link parsing (docs/google-drive-spec.md §5.7, §12.4).
#include "cloud/links.hpp"
#include "cloud/types.hpp"
#include "fuzz_support.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    if (auto l = mpvx::cloud::parse_drive_link(in)) {
        FUZZ_ASSERT(mpvx::cloud::is_drive_id(l->id));  // safe to put into a request path
        FUZZ_ASSERT(in.starts_with("http://") || in.starts_with("https://"));
    }
    return 0;
}
