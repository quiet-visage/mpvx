// Fuzz target: yt-dlp progress-line parsing (docs/google-drive-spec.md §7.5.2, §12.4).
#include "cloud/ytdlp.hpp"
#include "fuzz_support.hpp"

#include <cmath>
#include <cstddef>
#include <cstdint>

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    if (auto p = mpvx::cloud::parse_progress_line(in)) {
        FUZZ_ASSERT(!p->status.empty());
        FUZZ_ASSERT(p->status.data() >= in.data() && p->status.data() + p->status.size() <= in.data() + in.size());
        FUZZ_ASSERT(std::isfinite(p->speed) && p->speed >= 0);
        FUZZ_ASSERT(std::isfinite(p->eta) && (std::abs(p->eta + 1.0) < 1e-9 || p->eta >= 0));
    }
    return 0;
}
