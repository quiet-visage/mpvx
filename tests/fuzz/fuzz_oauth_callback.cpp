// Fuzz target: the raw HTTP request bytes the OAuth loopback listener receives
// (docs/google-drive-spec.md §4.3, §10.4, §12.4).
#include "cloud/loopback.hpp"
#include "cloud/oauth.hpp"
#include "fuzz_support.hpp"

#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    using namespace mpvx::cloud::oauth;
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    const CallbackParse r = parse_callback_request(in, 4000);
    if (const auto* cb = std::get_if<CallbackResult>(&r)) {
        FUZZ_ASSERT(in.starts_with("GET /?"));
        FUZZ_ASSERT(in.find("127.0.0.1:4000") != std::string_view::npos);  // only this listener's Host
        FUZZ_ASSERT(!cb->code.empty() || !cb->error.empty());
    }
    (void)percent_decode(in);
    return 0;
}
