// Fuzz target: chord parsing/formatting and key normalization (docs/configuration-ui-spec.md
// §7.2.2, §8.5, §8.6).

#include "fuzz_support.hpp"
#include "mpvx/keymap.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace {

std::string utf8(char32_t cp) {
    std::string out;
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
    return out;
}

void check_canonical(mpvx::KeyChord c) {
    FUZZ_ASSERT(c.valid());
    const std::string s = mpvx::format_chord(c);
    const auto back = mpvx::parse_chord(s);
    FUZZ_ASSERT(back.has_value() && *back == c);
    FUZZ_ASSERT(mpvx::format_chord(*back) == s);
    FUZZ_ASSERT(!mpvx::format_chord_caps(c).empty());
    FUZZ_ASSERT(!mpvx::chord_a11y(c).empty());
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);

    // 1. For any string that parses: parse(format(parse(s))) == parse(s).
    if (const auto c = mpvx::parse_chord(in)) check_canonical(*c);

    // 2. Arbitrary KeyInput (first byte: modifier bits, rest: text): normalization never
    //    crashes, and normalizing the result's own text again is a fixed point.
    if (size >= 1) {
        const uint8_t bits = data[0];
        const auto n = mpvx::normalize_key(in.substr(1), bits & 1, bits & 2, bits & 4, bits & 8);
        if (n) {
            check_canonical(*n);
            const auto again = mpvx::normalize_key(utf8(n->key), mpvx::has(n->mods, mpvx::Mods::Ctrl),
                                                   mpvx::has(n->mods, mpvx::Mods::Alt),
                                                   mpvx::has(n->mods, mpvx::Mods::Shift),
                                                   mpvx::has(n->mods, mpvx::Mods::Super));
            FUZZ_ASSERT(again.has_value() && *again == *n);
        }
    }
    return 0;
}
