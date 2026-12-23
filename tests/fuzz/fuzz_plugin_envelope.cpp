// Fuzz target: a plugin's output (docs/plugin-system-spec.md §5.2, §28.1).
#include "fuzz_support.hpp"
#include "sdk/channel.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <variant>
#include <vector>

using namespace mpvx::plugin;

namespace {

std::vector<std::string> split(std::string_view in, std::size_t chunk) {
    LineSplitter s;
    std::vector<std::string> lines;
    for (std::size_t at = 0; at < in.size(); at += chunk) FUZZ_ASSERT(s.feed(in.substr(at, chunk), lines));
    FUZZ_ASSERT(s.finish(lines));
    return lines;
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    const std::string_view in(reinterpret_cast<const char*>(data), size);
    const auto lines = split(in, std::max<std::size_t>(size, 1));
    FUZZ_ASSERT(lines == split(in, 1));
    FUZZ_ASSERT(lines == split(in, 7));
    for (const std::string& line : lines) {
        FUZZ_ASSERT(!line.contains('\n'));
        const Decoded d = decode_line(line);
        const auto* const m = std::get_if<Message>(&d);
        if (m == nullptr) continue;
        std::string again = encode(*m);
        FUZZ_ASSERT(again.ends_with('\n') && std::ranges::count(again, '\n') == 1);
        again.pop_back();
        const Decoded back = decode_line(again);
        FUZZ_ASSERT(std::holds_alternative<Message>(back));
        // Written out again, it stays the same: the first reading has only dropped what isn't kept.
        FUZZ_ASSERT(encode(std::get<Message>(back)) == again + "\n");
    }
    return 0;
}
