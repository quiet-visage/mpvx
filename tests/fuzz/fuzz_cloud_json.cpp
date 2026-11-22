// Fuzz target: Google Drive / OAuth / yt-dlp wire DTO decoding (docs/google-drive-spec.md §10.7,
// §12.4). One binary per DTO, chosen by MPVX_FUZZ_DTO at compile time: fuzz_cloud_json_<dto>.
#include "cloud/accounts.hpp"
#include "cloud/drive_index.hpp"
#include "cloud/json.hpp"
#include "cloud/wire/drive.hpp"
#include "cloud/wire/oauth.hpp"
#include "cloud/wire/ytdlp.hpp"
#include "cloud/ytdlp.hpp"
#include "fuzz_support.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

using namespace mpvx::cloud;

namespace {

template <typename T>
void check(std::string_view in) {
    auto r = json::read<T>(in);
    if (!r) {
        FUZZ_ASSERT(r.error().code == ErrorCode::Parse);
        return;
    }
    // Whatever decodes re-encodes and decodes again.
    const std::string out = json::write(*r);
    auto back = json::read<T>(out);
    FUZZ_ASSERT(back.has_value());
    FUZZ_ASSERT(json::write(*back) == out);
    if constexpr (std::is_same_v<T, wire::FileList>) {
        for (const auto& f : r->files) {
            if (auto n = node_from_wire(f)) FUZZ_ASSERT(mpvx::is_drive_id(n->id));
        }
    } else if constexpr (std::is_same_v<T, wire::ytdlp::InfoDict>) {
        if (auto p = plan_transfer(*r); p && p->kind == TransferKind::Direct) FUZZ_ASSERT(!p->media_url.empty());
    } else if constexpr (std::is_same_v<T, wire::ClientSecretFile>) {
        (void)parse_client_secret_json(in);
    }
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    check<MPVX_FUZZ_DTO>(std::string_view(reinterpret_cast<const char*>(data), size));
    return 0;
}
