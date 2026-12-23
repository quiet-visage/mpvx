// Fuzz target: addresses and headers that a plugin gives mpvx (docs/plugin-system-spec.md §8.2,
// §28.1). Input: the address, then a header in each line.
#include "fuzz_support.hpp"
#include "plugin/http_rules.hpp"
#include "plugin/manifest.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

using namespace mpvx::plugin;

namespace {

const std::vector<std::string> kHosts{"video.example.com", "*.example.org"};

[[nodiscard]] bool covered(std::string_view host) {
    constexpr std::string_view suffix = ".example.org";
    std::string h(host);
    std::ranges::transform(h, h.begin(), [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
    return h == "video.example.com" || (h.size() > suffix.size() && h.ends_with(suffix));
}

} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    std::string_view text(reinterpret_cast<const char*>(data), size);
    const auto line = [&text] {
        const std::string_view l = text.substr(0, text.find('\n'));
        text.remove_prefix(std::min(text.size(), l.size() + 1));
        return l;
    };
    HttpSource s;
    s.url = line();
    FUZZ_ASSERT(!host_matches(s.url, kHosts) || covered(s.url));
    while (!text.empty()) {
        const std::string_view l = line();
        const std::size_t colon = l.find(':');
        s.headers.emplace_back(l.substr(0, colon), colon == std::string_view::npos ? std::string_view() : l.substr(colon + 1));
    }
    if (!check_http_source(s, kHosts)) return 0;

    std::string_view host = s.url;
    FUZZ_ASSERT(host.starts_with("https://") && host.size() <= kMaxHttpUrl);
    host.remove_prefix(8);
    host = host.substr(0, host.find_first_of("/?#"));
    FUZZ_ASSERT(!host.contains('@') && !host.contains('\\'));
    host = host.substr(0, host.find(':'));
    FUZZ_ASSERT(covered(host));
    FUZZ_ASSERT(s.headers.size() <= kMaxHttpHeaders);
    std::size_t bytes = 0;
    for (const auto& [name, value] : s.headers) {
        FUZZ_ASSERT(!name.empty());
        FUZZ_ASSERT(std::ranges::all_of(name, [](char c) { return c > ' ' && c < 0x7f && c != ':'; }));
        FUZZ_ASSERT(std::ranges::none_of(value, [](char c) { return (static_cast<unsigned char>(c) < ' ' && c != '\t') || c == 0x7f; }));
        bytes += name.size() + value.size();
    }
    FUZZ_ASSERT(bytes <= kMaxHttpHeaderBytes);
    return 0;
}
