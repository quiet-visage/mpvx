// Fuzz target: the library search scorer (mpvx/fuzzy.hpp). Input is "<query>\n<text>". A score
// is only ever given to a real in-order match, never under the quality floor, and is the same
// on a second call (the DP rows are reused scratch).

#include "fuzz_support.hpp"
#include "mpvx/fuzzy.hpp"

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace {

bool is_subsequence(std::string_view tok, std::string_view text) {
    std::size_t j = 0;
    for (char c : tok) {
        auto lower = [](char t) { return (t >= 'A' && t <= 'Z') ? static_cast<char>(t | 0x20) : t; };
        while (j < text.size() && lower(text[j]) != c) ++j;
        if (j == text.size()) return false;
        ++j;
    }
    return true;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    const std::size_t nl = in.find('\n');
    const std::string_view query = nl == std::string_view::npos ? in : in.substr(0, nl);
    const std::string_view text = nl == std::string_view::npos ? std::string_view() : in.substr(nl + 1);

    const mpvx::FuzzyQuery q(query);
    for (const auto& tok : q.tokens()) {
        FUZZ_ASSERT(!tok.empty() && tok.size() <= mpvx::fuzzy::kMaxTokenBytes);
        const auto a = mpvx::fuzzy_score_token(tok, text);
        const auto b = mpvx::fuzzy_score_token(tok, text);
        FUZZ_ASSERT(a == b);
        if (a) {
            FUZZ_ASSERT(is_subsequence(tok, text));
            FUZZ_ASSERT(*a > 0);
        }
    }
    const auto m = q.match({text});
    if (q.empty()) FUZZ_ASSERT(m == 0);
    return 0;
}
